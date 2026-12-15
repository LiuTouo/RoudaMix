//! 應用層設定(bridge 自己的偏好,engine 不涉入)— 一般版存 app data dir；
//! portable 版存主程式旁的 data/settings.json。
//! P1-E:typed schema + 版本 migration + 原子寫入。
//! - 讀檔必經 `normalize`:known field 型別錯/值非法 → 回預設 + warning(UI 可呈現);
//!   未知鍵保留(向前相容,寫回時合併)。
//! - 寫檔 = 同目錄 temp → sync_all → 舊檔搬 `.bak` → rename 替換
//!   (與 engine session.cpp 同款契約:任何時刻中斷,正式檔要嘛舊版要嘛新版)。
//! - `last_working_device`/`last_working_buffer`(P1-D):只在 start 成功後由 UI 寫入,
//!   engine 裝置啟動偏好用。

use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use tauri::AppHandle;

pub const SCHEMA_VERSION: u32 = 3;

/// blank | last | folder(不接受任意字串;非法值 normalize 回 blank + warning)
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum StartupMode {
    Blank,
    Last,
    Folder,
}

/// 使用者按下主視窗關閉按鈕時的動作。None 代表尚未選擇，首次關閉時由 UI 詢問。
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum CloseBehavior {
    Tray,
    Exit,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "camelCase", default)]
pub struct Settings {
    pub schema_version: u32,
    pub startup_mode: StartupMode,
    pub session_dir: Option<String>,
    /// folder 模式:session_dir 內選定的檔名(空 = 空白 session)
    pub startup_file: Option<String>,
    /// last 模式:上次存/載的路徑
    pub last_session_path: Option<String>,
    /// P1-D:最後「成功啟動」的裝置/Buffer —— 只有成功才可寫入(失敗選擇不成偏好)
    pub last_working_device: Option<String>,
    pub last_working_buffer: Option<u32>,
    pub close_behavior: Option<CloseBehavior>,
    /// 僅由 Windows 登入自動啟動時，讓主視窗保持隱藏並常駐系統匣。
    pub start_minimized_on_autostart: bool,
    /// 啟動時自動更新(檢查→下載→安裝→重啟)；false = 啟動不檢查。
    pub check_updates_on_startup: bool,
    /// RoudaMix 介面與 VST 視窗工具列縮放百分比(75–150)，不縮放插件內容。
    pub ui_scale: u32,
    /// 監聽系統輸出軌靜音的全域快捷鍵(Tauri Shortcut 字串,如 "Ctrl+Shift+M");
    /// None = 未綁定。註冊與觸發由前端 global-shortcut plugin 處理。
    pub monitor_hotkey: Option<String>,
    /// 展開／收合全部 VST 面板的應用程式內快捷鍵(Shortcut 字串);
    /// None = 預設 Ctrl+V。比對與觸發由前端 keydown 處理(非全域)。
    pub vst_hotkey: Option<String>,
    /// P1-K 輸入靜音看門狗開關。降噪/閘門型麥克風(NVIDIA Broadcast 等)沒說話時
    /// 送出真數位零,會被看門狗誤判成斷源 —— 這類使用者需要能關掉警示。
    pub input_silence_alert: bool,
    /// 主介面字族名(本機已安裝)；None = 預設 IBM Plex Sans TC。
    /// 含引號等 CSS 字串逃脫字元的值會在 normalize 被退回預設（見 uiFont.ts 同規則）。
    pub ui_font_family: Option<String>,
    /// 頂層通知自動消失秒數(0 = 不自動消失,按一下才消失);預設 5 秒。
    pub notice_auto_dismiss_seconds: u32,
    /// Session 還原時 bypass 中的 plugin 是否延遲載入(deferred 佔位,
    /// un-bypass/retry 才真的載;重 plugin 初始可達數秒~數十秒)。
    /// 預設 false = 全加載等待。
    pub defer_bypassed_plugins: bool,
}

impl Default for Settings {
    fn default() -> Self {
        Self {
            schema_version: SCHEMA_VERSION,
            startup_mode: StartupMode::Blank,
            session_dir: None,
            startup_file: None,
            last_session_path: None,
            last_working_device: None,
            last_working_buffer: None,
            close_behavior: None,
            start_minimized_on_autostart: false,
            check_updates_on_startup: true,
            ui_scale: 100,
            monitor_hotkey: None,
            vst_hotkey: None,
            input_silence_alert: true,
            ui_font_family: None,
            notice_auto_dismiss_seconds: 5,
            defer_bypassed_plugins: false,
        }
    }
}

fn path(app: &AppHandle) -> Option<PathBuf> {
    crate::portable::app_data_dir(app)
        .ok()
        .map(|d| d.join("settings.json"))
}

/// set_settings 是 read-merge-write;Tauri command 併發執行,不互斥會互相
/// 覆蓋(如存 Session 的 rememberLastSession 撞上使用者改設定)。寫入路徑共用
/// 這把鎖(毒鎖照舊解,寫壞檔不該永久卡死設定)
static SETTINGS_IO: Mutex<()> = Mutex::new(());

/// 版本 migration 階梯:vN → vN+1。目前為 v3；未來欄位搬移
/// 在這裡加階段,`normalize` 拿到的永遠是當版形狀的原始 JSON。
fn migrate(mut raw: Value) -> Value {
    let cur = raw
        .get("schemaVersion")
        .and_then(Value::as_u64)
        .unwrap_or(0);
    if cur < SCHEMA_VERSION as u64 && raw.is_object() {
        if let Some(obj) = raw.as_object_mut() {
            // v0/v1 沒有關閉行為；保留未選狀態，讓 UI 在首次關閉時詢問。
            if cur < 2 {
                obj.entry("closeBehavior").or_insert(Value::Null);
            }
            // v0～v2 沒有自動啟動時縮小偏好；預設仍顯示主視窗。
            if cur < 3 {
                obj.entry("startMinimizedOnAutostart")
                    .or_insert(Value::Bool(false));
            }
            obj.insert("schemaVersion".into(), Value::from(SCHEMA_VERSION));
        }
    }
    raw
}

/// 讀到的原始 JSON → (normalized 文件, typed Settings, warnings)。
/// known field 型別錯/值非法 = 回預設 + warning(UI 可呈現);
/// 未知鍵保留在文件中(向前相容,寫回時由 merge 合併);
/// 檔案版本比本程式新時 typed 帶原版本號,寫回不得降級。
pub fn normalize(raw: Value) -> (Value, Settings, Vec<String>) {
    let mut s = Settings::default();
    let mut warnings = Vec::new();
    let Value::Object(obj) = raw else {
        return (
            Value::Object(Default::default()),
            s,
            vec!["settings 檔不是 JSON 物件,已回復全部預設".into()],
        );
    };
    for (k, v) in &obj {
        match k.as_str() {
            "schemaVersion" => {
                if v.as_u64() != Some(SCHEMA_VERSION as u64) {
                    match v.as_u64() {
                        Some(n) if n > SCHEMA_VERSION as u64 => {
                            warnings.push(format!(
                                "settings 檔版本(v{n})比本程式(v{SCHEMA_VERSION})新,已知欄位照讀"
                            ));
                            // typed 帶原版本號,merge 寫回時才不會把新版檔降級
                            if let Ok(n) = u32::try_from(n) {
                                s.schema_version = n;
                            }
                        }
                        Some(_) => {}
                        None => {
                            warnings.push("settings.schemaVersion 型別錯誤,已回復預設".into())
                        }
                    }
                }
            }
            "startupMode" => match v.as_str() {
                Some("blank") => s.startup_mode = StartupMode::Blank,
                Some("last") => s.startup_mode = StartupMode::Last,
                Some("folder") => s.startup_mode = StartupMode::Folder,
                Some(_) | None => warnings.push(format!(
                    "settings.startupMode 值不合法({v}),已回復預設 blank"
                )),
            },
            "sessionDir" => match opt_str(v) {
                Ok(v) => s.session_dir = v,
                Err(()) => warnings.push("settings.sessionDir 型別錯誤,已回復預設".into()),
            },
            "startupFile" => match opt_str(v) {
                Ok(v) => s.startup_file = v,
                Err(()) => warnings.push("settings.startupFile 型別錯誤,已回復預設".into()),
            },
            "lastSessionPath" => match opt_str(v) {
                Ok(v) => s.last_session_path = v,
                Err(()) => {
                    warnings.push("settings.lastSessionPath 型別錯誤,已回復預設".into())
                }
            },
            "lastWorkingDevice" => match opt_str(v) {
                Ok(v) => s.last_working_device = v,
                Err(()) => {
                    warnings.push("settings.lastWorkingDevice 型別錯誤,已回復預設".into())
                }
            },
            "lastWorkingBuffer" => match v.as_u64() {
                Some(n) if n <= 8192 => s.last_working_buffer = Some(n as u32),
                // null = 合法「無偏好」(WASAPI master 沒有 buffer,persistLastWorking 帶 null);
                // 當非法警告會在每次 set_settings 重複誤報(null 已被 serde 存回檔案)
                None if v.is_null() => s.last_working_buffer = None,
                Some(_) | None => {
                    warnings.push("settings.lastWorkingBuffer 值不合法,已回復預設".into())
                }
            },
            "closeBehavior" => match v.as_str() {
                Some("tray") => s.close_behavior = Some(CloseBehavior::Tray),
                Some("exit") => s.close_behavior = Some(CloseBehavior::Exit),
                None if v.is_null() => s.close_behavior = None,
                Some(_) | None => warnings.push(format!(
                    "settings.closeBehavior 值不合法({v}),已回復為首次關閉時詢問"
                )),
            },
            "startMinimizedOnAutostart" => match v.as_bool() {
                Some(value) => s.start_minimized_on_autostart = value,
                None => warnings
                    .push("settings.startMinimizedOnAutostart 型別錯誤,已回復預設 false".into()),
            },
            "checkUpdatesOnStartup" => match v.as_bool() {
                Some(value) => s.check_updates_on_startup = value,
                None => warnings.push("settings.checkUpdatesOnStartup 型別錯誤,已回復預設 true".into()),
            },
            "uiScale" => match v.as_u64() {
                Some(value) if (75..=150).contains(&value) => s.ui_scale = value as u32,
                _ => warnings.push("settings.uiScale 值不合法,已回復預設 100%".into()),
            },
            "monitorHotkey" => match opt_str(v) {
                Ok(v) => s.monitor_hotkey = v,
                Err(()) => {
                    warnings.push("settings.monitorHotkey 型別錯誤,已回復預設(未綁定)".into())
                }
            },
            "vstHotkey" => match opt_str(v) {
                Ok(v) => s.vst_hotkey = v,
                Err(()) => {
                    warnings.push("settings.vstHotkey 型別錯誤,已回復預設 Ctrl+V".into())
                }
            },
            "inputSilenceAlert" => match v.as_bool() {
                Some(value) => s.input_silence_alert = value,
                None => warnings.push("settings.inputSilenceAlert 型別錯誤,已回復預設 true".into()),
            },
            "noticeAutoDismissSeconds" => match v.as_u64() {
                Some(n) if n <= 120 => s.notice_auto_dismiss_seconds = n as u32,
                _ => warnings
                    .push("settings.noticeAutoDismissSeconds 值不合法,已回復預設 5 秒".into()),
            },
            "uiFontFamily" => match opt_font(v) {
                Ok(v) => s.ui_font_family = v,
                Err(()) => warnings
                    .push("settings.uiFontFamily 值不合法,已回復預設 IBM Plex Sans TC".into()),
            },
            _ => {} // 未知鍵:保留在文件中(merge 寫回)
        }
    }
    (Value::Object(obj), s, warnings)
}

fn opt_str(v: &Value) -> Result<Option<String>, ()> {
    match v {
        Value::Null => Ok(None),
        Value::String(s) => Ok(Some(s.clone())),
        _ => Err(()),
    }
}

/// 字族名安全檢查：非字串/空/過長/含 CSS 字串逃脫字元（引號、反斜線、分號、
/// 大括號、換行、NUL）→ Err。與 ui/src/lib/uiFont.ts 的 sanitizeFontFamily 同規則。
fn opt_font(v: &Value) -> Result<Option<String>, ()> {
    const MAX_LEN: usize = 64;
    let name = match v {
        Value::Null => return Ok(None),
        Value::String(s) => s.trim(),
        _ => return Err(()),
    };
    if name.is_empty()
        || name.len() > MAX_LEN
        || name.chars()
            .any(|c| matches!(c, '"' | '\\' | ';' | '{' | '}' | '\n' | '\r' | '\u{0}'))
    {
        return Err(());
    }
    Ok(Some(name.to_string()))
}

/// 列出本機已安裝字型族名（設定 → 通用 → 介面字型選單）。
/// 讀 HKLM + HKCU 的 Fonts 登錄值名，去 (TrueType)/(OpenType) 尾碼與 " & " 複合名、
/// 去樣式後綴（Bold/Italic…），去重排序。讀不到回 Err，UI 退回純預設清單。
#[tauri::command]
pub fn list_system_fonts() -> Result<Vec<String>, String> {
    #[cfg(windows)]
    {
        use winreg::enums::HKEY_CURRENT_USER;
        use winreg::enums::HKEY_LOCAL_MACHINE;
        use winreg::RegKey;
        let mut names: Vec<String> = Vec::new();
        for hive in [HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER] {
            let key = RegKey::predef(hive)
                .open_subkey("SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts")
                .map_err(|e| format!("無法讀取系統字型登錄({e})"))?;
            for (value_name, _) in key.enum_values().flatten() {
                if let Some(family) = font_family_from_registry_name(&value_name) {
                    if !names.iter().any(|n: &String| n.eq_ignore_ascii_case(&family)) {
                        names.push(family);
                    }
                }
            }
        }
        names.sort_by_key(|a| a.to_lowercase());
        Ok(names)
    }
    #[cfg(not(windows))]
    {
        Err("僅 Windows 支援字型列舉".into())
    }
}

/// 登錄值名 → CSS 字族名。"Segoe UI Bold (TrueType)" → "Segoe UI"；
/// "Microsoft JhengHei & 微軟正黑體 (TrueType)" → "Microsoft JhengHei"。
/// 樣式後綴一併去掉（清單以家族為單位；粗斜體由 CSS 權重處理）。
fn font_family_from_registry_name(raw: &str) -> Option<String> {
    const STYLE_SUFFIXES: [&str; 12] = [
        " Bold", " Italic", " Oblique", " Regular", " SemiBold", " Semibold",
        " Light", " Thin", " Medium", " Black", " ExtraBold", " UltraBold",
    ];
    let base = raw.split(" (")          // 去 " (TrueType)" 等尾碼
        .next()?
        .split(" & ").next()?           // 複合名取拉丁名
        .trim();
    if base.is_empty() || base.contains('(') {
        return None; // 純尾碼名(如 "(TrueType)")不是字族
    }
    let mut family = base.to_string();
    let mut changed = true;
    while changed {
        changed = false;
        for suffix in STYLE_SUFFIXES {
            let lower = family.to_lowercase();
            if lower.ends_with(&suffix.to_lowercase()) {
                family.truncate(family.len() - suffix.len());
                changed = true;
            }
        }
    }
    let family = family.trim();
    (!family.is_empty()).then(|| family.to_string())
}

/// typed 欄位覆蓋進原始 JSON(未知鍵保留),寫檔用
pub fn merge(mut raw: Value, s: &Settings) -> Value {
    if !raw.is_object() {
        raw = Value::Object(Default::default());
    }
    if let Some(obj) = raw.as_object_mut() {
        let sv = serde_json::to_value(s).unwrap_or_default();
        if let Value::Object(sv_obj) = sv {
            for (k, v) in sv_obj {
                obj.insert(k, v);
            }
        }
    }
    raw
}

/// 原子寫入:同目錄 temp → flush(sync_all)→ 舊檔搬 `.bak` → rename 替換。
/// 失敗 = 舊檔不動、Err 帶原因(UI 顯示,不靜默)。
pub fn save_to(p: &Path, v: &Value) -> Result<(), String> {
    let text = serde_json::to_string_pretty(v).map_err(|e| e.to_string())?;
    if let Some(dir) = p.parent() {
        fs::create_dir_all(dir).map_err(|e| e.to_string())?;
    }
    let mut tmp = p.to_path_buf();
    tmp.set_extension("json.tmp");
    let mut bak = p.to_path_buf();
    bak.set_extension("json.bak");
    {
        let mut f = fs::File::create(&tmp).map_err(|e| format!("建立暫存檔失敗: {e}"))?;
        f.write_all(text.as_bytes())
            .and_then(|()| f.sync_all())
            .map_err(|e| {
                let _ = fs::remove_file(&tmp);
                format!("寫入暫存檔失敗: {e}")
            })?;
    }
    let had_old = p.exists();
    if had_old {
        let _ = fs::remove_file(&bak); // 上輪 .bak 讓位(只保一版)
        fs::rename(p, &bak).map_err(|e| {
            let _ = fs::remove_file(&tmp);
            format!("備份舊設定失敗: {e}")
        })?;
    }
    fs::rename(&tmp, p).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        if had_old {
            let _ = fs::rename(&bak, p); // 搬回復原
        }
        format!("取代設定檔失敗: {e}")
    })
}

/// 主檔讀不到時回退 `.bak`(save_to 兩段 rename 之間崩潰會讓主檔瞬間不存在)。
fn read_text_with_bak(p: &Path) -> Option<(String, bool)> {
    match fs::read_to_string(p) {
        Ok(t) => Some((t, false)),
        Err(_) => {
            let mut bak = p.to_path_buf();
            bak.set_extension("json.bak");
            fs::read_to_string(&bak).ok().map(|t| (t, true))
        }
    }
}

/// 讀檔+解析成 raw 文件,回傳「檔案層」warning(主檔遺失由 .bak 回復/檔案損壞)。
/// 欄位層警告刻意不在此產生:set_settings 二次 normalize 時才判,避免同壞欄位回報兩次。
fn read_doc(p: &Path) -> (Value, Vec<String>) {
    let mut warnings = Vec::new();
    let Some((text, from_bak)) = read_text_with_bak(p) else {
        return (Value::Object(Default::default()), warnings);
    };
    if from_bak {
        warnings.push("settings 主檔遺失,已由 .json.bak 備份回復".into());
    }
    match serde_json::from_str::<Value>(&text) {
        Ok(raw) => (raw, warnings),
        Err(e) => {
            // 主檔讀得到但內容壞:先試 .bak,救回内容,否则下次存檔會把
            // 壞主檔輪替進 .bak,唯一好備份同時被刪(全設定不可逆遺失)。
            let mut bak = p.to_path_buf();
            bak.set_extension("json.bak");
            if let Ok(bak_text) = fs::read_to_string(&bak) {
                if let Ok(raw) = serde_json::from_str::<Value>(&bak_text) {
                    warnings.push(format!("settings 主檔損壞({e}),已由 .json.bak 備份回復"));
                    return (raw, warnings);
                }
            }
            warnings.push(format!("settings 檔損壞({e}),已回復全部預設"));
            (Value::Object(Default::default()), warnings)
        }
    }
}

/// 讀 + migrate + normalize。檔案不見 = 預設值(乾淨啟動,不算 warning);
/// 壞 JSON/壞欄位 = 預設 + warning。生產路徑走 load_raw;此函式供測試以路徑操作。
#[allow(dead_code)]
pub fn load_from(p: &Path) -> (Settings, Vec<String>) {
    let (raw, mut warnings) = read_doc(p);
    let (_, s, w) = normalize(migrate(raw));
    warnings.extend(w);
    (s, warnings)
}

/// 單次讀檔+解析(原先雙重讀檔雙重解析);文件帶 migrate+normalize 後形狀(未知鍵保留)。
fn load_raw(app: &AppHandle) -> (Value, Settings, Vec<String>) {
    let (raw, mut warnings) = read_doc(&path(app).unwrap_or_default());
    let (doc, s, w) = normalize(migrate(raw));
    warnings.extend(w);
    (doc, s, warnings)
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SettingsReply {
    pub settings: Settings,
    pub warnings: Vec<String>,
}

#[tauri::command]
pub fn get_settings(app: AppHandle) -> SettingsReply {
    let (_, s, w) = load_raw(&app);
    SettingsReply { settings: s, warnings: w }
}

/// 淺合併:只覆蓋 patch 帶的鍵;寫入前重 normalize(known field 壞值回預設+warning)
#[tauri::command]
pub fn set_settings(app: AppHandle, patch: Value) -> Result<SettingsReply, String> {
    let _io = SETTINGS_IO.lock().unwrap_or_else(|e| e.into_inner());
    // 稽核 run-1 hardening:patch 無上限會讓 settings.json 無限成長(同 user DoS)
    if serde_json::to_vec(&patch).map(|b| b.len()).unwrap_or(usize::MAX) > 64 * 1024 {
        return Err("settings patch 超過 64 KiB 上限".into());
    }
    let p = path(&app).ok_or("no app data dir")?;
    // 檔案層 warning(.bak 回復/損壞)只此一份;欄位層以 patch 合併後的 normalize 為準
    let (mut raw, mut warnings) = read_doc(&p);
    // 非 Object patch = 前端程式錯誤;靜默略過會照樣改寫檔案,必須回 Err
    let Value::Object(patch_obj) = patch else {
        return Err("settings patch 必須是 JSON 物件".into());
    };
    // patch 先進文件(未知鍵保留、known 鍵覆蓋),再一次 normalize 全量驗證
    if let Value::Object(raw_obj) = &mut raw {
        for (k, v) in patch_obj {
            raw_obj.insert(k, v);
        }
    }
    let (doc, cur, w2) = normalize(migrate(raw));
    warnings.extend(w2);
    // 寫回基底用 normalized 文件(帶未知鍵與原版本號),而非純 typed 序列化
    save_to(&p, &merge(doc, &cur))?;
    Ok(SettingsReply { settings: cur, warnings })
}

/// 列出資料夾內 .rmsession(檔名,排序)。副檔名不分大小寫;只列 regular file。
/// 稽核 run-1:僅接受本 launch 對話框核准的資料夾,或設定檔持久化的
/// sessionDir(啟動還原 folder 模式要用);拿掉任意目錄存在性 oracle。
#[tauri::command]
pub fn list_sessions(app: AppHandle, dir: String) -> Result<Vec<String>, String> {
    let allowed = crate::fs_guard::folder_approved(&dir) || {
        let (_, s, _) = load_raw(&app);
        match &s.session_dir {
            Some(configured) => {
                let norm = |x: &str| x.replace('\\', "/").to_lowercase();
                norm(configured) == norm(&dir)
            }
            None => false,
        }
    };
    if !allowed {
        return Err(format!("資料夾未核准:{dir}"));
    }
    let md = fs::metadata(&dir).map_err(|e| format!("資料夾無法存取({dir}):{e}"))?;
    if !md.is_dir() {
        return Err(format!("不是資料夾:{dir}"));
    }
    let mut names: Vec<String> = fs::read_dir(&dir)
        .map_err(|e| format!("讀取資料夾失敗({dir}):{e}"))?
        .filter_map(|e| e.ok())
        .filter(|e| e.file_type().map(|t| t.is_file()).unwrap_or(false))
        .filter(|e| {
            e.path()
                .extension()
                .is_some_and(|x| x.eq_ignore_ascii_case("rmsession"))
        })
        .filter_map(|e| e.file_name().into_string().ok())
        .collect();
    names.sort();
    Ok(names)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn tmp_path(tag: &str) -> PathBuf {
        let p = std::env::temp_dir().join(format!("rmx-settings-test-{tag}.json"));
        let _ = fs::remove_file(&p);
        let mut bak = p.clone();
        bak.set_extension("json.bak");
        let _ = fs::remove_file(&bak);
        p
    }

    #[test]
    fn load_falls_back_to_bak_when_primary_missing() {
        let p = tmp_path("bak-fallback");
        let s: Settings = serde_json::from_value(json!({"uiScale": 125})).unwrap();
        save_to(&p, &merge(json!({}), &s)).unwrap();
        let mut bak = p.clone();
        bak.set_extension("json.bak");
        // 模擬 save_to 兩段 rename 之間崩潰:主檔已搬走、新檔尚未就位
        fs::rename(&p, &bak).unwrap();
        let (loaded, warnings) = load_from(&p);
        assert_eq!(loaded.ui_scale, 125);
        assert_eq!(warnings.len(), 1);
        assert!(warnings[0].contains(".bak"));
        let _ = fs::remove_file(&bak);
    }

    #[test]
    fn load_falls_back_to_bak_when_primary_corrupt() {
        let p = tmp_path("bak-corrupt");
        let s: Settings = serde_json::from_value(json!({"uiScale": 125})).unwrap();
        let doc = merge(json!({}), &s);
        save_to(&p, &doc).unwrap();
        save_to(&p, &doc).unwrap(); // 第二次存檔才會產生 .bak(輪替上輪主檔)
        fs::write(&p, "{\"corrupt").unwrap(); // 主檔讀得到但 JSON 壞
        let (loaded, warnings) = load_from(&p);
        assert_eq!(loaded.ui_scale, 125);
        assert_eq!(warnings.len(), 1);
        assert!(warnings[0].contains(".bak"));
        // 救回後再存檔:主檔是好內容,不得被回復成預設
        let _ = save_to(&p, &merge(json!({}), &loaded));
        let (reloaded, reloaded_warnings) = load_from(&p);
        assert_eq!(reloaded.ui_scale, 125);
        assert!(reloaded_warnings.is_empty());
        let _ = fs::remove_file(&p);
        let mut bak = p.clone();
        bak.set_extension("json.bak");
        let _ = fs::remove_file(&bak);
    }

    #[test]
    fn load_without_primary_and_bak_is_clean_defaults() {
        let p = tmp_path("bak-clean");
        let (s, warnings) = load_from(&p);
        assert_eq!(s, Settings::default());
        assert!(warnings.is_empty());
    }

    #[test]
    fn file_level_and_field_level_warnings_are_separate() {
        let p = tmp_path("warn-split");
        fs::write(&p, "{\"uiScale\": 999}").unwrap(); // 壞欄位:不在檔案層警告
        let (raw, file_warnings) = read_doc(&p);
        assert!(raw.is_object());
        assert!(file_warnings.is_empty());
        let (_, _, w) = normalize(migrate(raw));
        assert_eq!(w.len(), 1); // 欄位警告由 normalize 統一判,set_settings 不會重複
        fs::remove_file(&p).unwrap();
    }

    #[test]
    fn update_preference_defaults_validates_and_persists() {
        assert!(normalize(serde_json::json!({})).1.check_updates_on_startup);
        let (_, invalid, warnings) = normalize(serde_json::json!({"checkUpdatesOnStartup": "yes"}));
        assert!(invalid.check_updates_on_startup);
        assert_eq!(warnings.len(), 1);
        let (_, settings, warnings) = normalize(serde_json::json!({"checkUpdatesOnStartup": false, "lastWorkingBuffer": 256}));
        assert!(warnings.is_empty());
        let path = tmp_path("update-preference");
        save_to(&path, &merge(serde_json::json!({}), &settings)).unwrap();
        let (loaded, warnings) = load_from(&path);
        assert!(!loaded.check_updates_on_startup);
        assert!(warnings.is_empty());
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn ui_scale_defaults_validates_and_persists() {
        let (_, legacy, warnings) = normalize(migrate(json!({"schemaVersion": 2})));
        assert_eq!(legacy.ui_scale, 100);
        assert!(warnings.is_empty());
        assert_eq!(serde_json::from_value::<Settings>(json!({})).unwrap().ui_scale, 100);

        for scale in [75, 100, 125, 150] {
            let (_, settings, warnings) = normalize(json!({"uiScale": scale}));
            assert_eq!(settings.ui_scale, scale);
            assert!(warnings.is_empty());
        }
        for value in [json!(0), json!(-1), json!(74), json!(151), json!(100.5), json!("125"), json!(null), json!(true)] {
            let (_, settings, warnings) = normalize(json!({"uiScale": value}));
            assert_eq!(settings.ui_scale, 100);
            assert_eq!(warnings.len(), 1);
        }

        let path = tmp_path("ui-scale");
        let (_, settings, _) = normalize(json!({"uiScale": 125, "lastWorkingBuffer": 256}));
        save_to(&path, &merge(json!({}), &settings)).unwrap();
        let (loaded, warnings) = load_from(&path);
        assert_eq!(loaded.ui_scale, 125);
        assert_eq!(loaded.last_working_buffer, Some(256));
        assert!(warnings.is_empty());
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn normalize_defaults_on_bad_types() {
        let (_, s, w) = normalize(json!({
            "startupMode": 123,
            "sessionDir": 42,
            "lastWorkingBuffer": "big",
            "startMinimizedOnAutostart": "yes",
            "unknownKey": "kept"
        }));
        assert_eq!(s.startup_mode, StartupMode::Blank);
        assert_eq!(s.session_dir, None);
        assert_eq!(s.last_working_buffer, None);
        assert_eq!(w.len(), 4); // 四個壞欄位各一條 warning
    }

    #[test]
    fn normalize_accepts_valid() {
        let (_, s, w) = normalize(json!({
            "startupMode": "folder",
            "sessionDir": "C:/x",
            "startupFile": "a.rmsession",
            "lastWorkingDevice": "asio:dev1",
            "lastWorkingBuffer": 256,
            "startMinimizedOnAutostart": true
        }));
        assert_eq!(s.startup_mode, StartupMode::Folder);
        assert_eq!(s.session_dir.as_deref(), Some("C:/x"));
        assert_eq!(s.last_working_device.as_deref(), Some("asio:dev1"));
        assert_eq!(s.last_working_buffer, Some(256));
        assert!(s.start_minimized_on_autostart);
        assert!(w.is_empty());
    }

    #[test]
    fn normalize_monitor_hotkey() {
        let (_, s, w) = normalize(json!({"monitorHotkey": "Ctrl+Shift+M"}));
        assert_eq!(s.monitor_hotkey.as_deref(), Some("Ctrl+Shift+M"));
        assert!(w.is_empty());

        // 未綁定(null)合法
        let (_, s, w) = normalize(json!({"monitorHotkey": null}));
        assert_eq!(s.monitor_hotkey, None);
        assert!(w.is_empty());

        // 型別錯 → 回預設 None + warning
        let (_, s, w) = normalize(json!({"monitorHotkey": 42}));
        assert_eq!(s.monitor_hotkey, None);
        assert_eq!(w.len(), 1);
    }

    #[test]
    fn normalize_vst_hotkey() {
        let (_, s, w) = normalize(json!({"vstHotkey": "Ctrl+Shift+L"}));
        assert_eq!(s.vst_hotkey.as_deref(), Some("Ctrl+Shift+L"));
        assert!(w.is_empty());

        // null = 預設 Ctrl+V，合法
        let (_, s, w) = normalize(json!({"vstHotkey": null}));
        assert_eq!(s.vst_hotkey, None);
        assert!(w.is_empty());

        let (_, s, w) = normalize(json!({"vstHotkey": true}));
        assert_eq!(s.vst_hotkey, None);
        assert_eq!(w.len(), 1);
    }

    #[test]
    fn normalize_last_working_buffer_null_is_legitimate() {
        // WASAPI master 沒有 buffer:persistLastWorking("wasapi", null) 會存 null。
        // null = 合法「無偏好」,不得警告 —— 否則每次 set_settings(含存 Session 後的
        // rememberLastSession)都會誤報「設定有部分值不合法」。
        let (_, s, w) = normalize(json!({"lastWorkingDevice": "wasapi", "lastWorkingBuffer": null}));
        assert_eq!(s.last_working_device.as_deref(), Some("wasapi"));
        assert_eq!(s.last_working_buffer, None);
        assert!(w.is_empty());

        // 使用者實際 settings.json 形狀:null 已被 serde 序列化存檔,每欄位重驗也要零警告
        let (_, s, w) = normalize(json!({
            "checkUpdatesOnStartup": true,
            "closeBehavior": "tray",
            "lastSessionPath": "D:/x/liut.rmsession",
            "lastWorkingBuffer": null,
            "lastWorkingDevice": "wasapi",
            "monitorHotkey": null,
            "schemaVersion": 3,
            "sessionDir": "D:/Software/RoudaMix",
            "startMinimizedOnAutostart": true,
            "startupFile": "liut.rmsession",
            "startupMode": "folder"
        }));
        assert!(w.is_empty(), "warnings: {w:?}");
        assert_eq!(s.last_working_device.as_deref(), Some("wasapi"));

        // 超出上限仍是非法值
        let (_, s, w) = normalize(json!({"lastWorkingBuffer": 9999}));
        assert_eq!(s.last_working_buffer, None);
        assert_eq!(w.len(), 1);
    }

    #[test]
    fn normalize_rejects_unknown_mode_value() {
        let (_, s, w) = normalize(json!({"startupMode": "yolo"}));
        assert_eq!(s.startup_mode, StartupMode::Blank);
        assert_eq!(w.len(), 1);
    }

    #[test]
    fn normalize_non_object_is_default() {
        let (_, s, w) = normalize(json!("oops"));
        assert_eq!(s, Settings::default());
        assert_eq!(w.len(), 1);
    }

    #[test]
    fn migrate_v0_adds_version() {
        let m = migrate(json!({"startupMode": "last"}));
        assert_eq!(m["schemaVersion"], json!(SCHEMA_VERSION));
        assert_eq!(m["startupMode"], json!("last"));
        assert_eq!(m["closeBehavior"], Value::Null);
        assert_eq!(m["startMinimizedOnAutostart"], json!(false));
    }

    #[test]
    fn migrate_v1_adds_unselected_close_behavior() {
        let m = migrate(json!({"schemaVersion": 1, "startupMode": "blank"}));
        assert_eq!(m["schemaVersion"], json!(SCHEMA_VERSION));
        assert_eq!(m["closeBehavior"], Value::Null);
        assert_eq!(m["startMinimizedOnAutostart"], json!(false));
    }

    #[test]
    fn migrate_v2_adds_start_minimized_default() {
        let m = migrate(json!({
            "schemaVersion": 2,
            "closeBehavior": "tray"
        }));
        assert_eq!(m["schemaVersion"], json!(SCHEMA_VERSION));
        assert_eq!(m["closeBehavior"], json!("tray"));
        assert_eq!(m["startMinimizedOnAutostart"], json!(false));
    }

    #[test]
    fn normalize_input_silence_alert() {
        let (_, s, w) = normalize(json!({"inputSilenceAlert": false}));
        assert!(!s.input_silence_alert);
        assert!(w.is_empty());

        // 缺欄位 = 預設開啟(既有使用者升級後行為不變)
        let (_, s, w) = normalize(json!({}));
        assert!(s.input_silence_alert);
        assert!(w.is_empty());

        let (_, s, w) = normalize(json!({"inputSilenceAlert": "off"}));
        assert!(s.input_silence_alert);
        assert_eq!(w.len(), 1);

        let path = tmp_path("input-silence-alert");
        let (_, s, _) = normalize(json!({"inputSilenceAlert": false}));
        save_to(&path, &merge(json!({}), &s)).unwrap();
        let (loaded, w) = load_from(&path);
        assert!(!loaded.input_silence_alert);
        assert!(w.is_empty());
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn normalize_notice_auto_dismiss_seconds() {
        // 缺欄位 = 預設 5 秒(既有使用者升級後行為改為 5 秒自動消失,零警告)
        let (_, s, w) = normalize(json!({}));
        assert_eq!(s.notice_auto_dismiss_seconds, 5);
        assert!(w.is_empty());

        for good in [0u64, 3, 5, 10, 120] {
            let (_, s, w) = normalize(json!({ "noticeAutoDismissSeconds": good }));
            assert_eq!(s.notice_auto_dismiss_seconds, good as u32);
            assert!(w.is_empty());
        }
        for bad in [json!(121), json!(-1), json!(2.5), json!("5"), json!(null), json!(true)] {
            let (_, s, w) = normalize(json!({ "noticeAutoDismissSeconds": bad }));
            assert_eq!(s.notice_auto_dismiss_seconds, 5, "bad value {bad} 應回預設");
            assert_eq!(w.len(), 1, "bad value {bad} 應帶 warning");
        }
    }

    #[test]
    fn normalize_close_behavior() {
        let (_, tray, tray_warnings) = normalize(json!({"closeBehavior": "tray"}));
        assert_eq!(tray.close_behavior, Some(CloseBehavior::Tray));
        assert!(tray_warnings.is_empty());

        let (_, exit, exit_warnings) = normalize(json!({"closeBehavior": "exit"}));
        assert_eq!(exit.close_behavior, Some(CloseBehavior::Exit));
        assert!(exit_warnings.is_empty());

        let (_, invalid, invalid_warnings) = normalize(json!({"closeBehavior": "later"}));
        assert_eq!(invalid.close_behavior, None);
        assert_eq!(invalid_warnings.len(), 1);
    }

    #[test]
    fn merge_keeps_unknown_keys() {
        let raw = json!({"unknownKey": "kept", "startupMode": "last"});
        let mut s = Settings::default();
        s.startup_mode = StartupMode::Folder;
        let out = merge(raw, &s);
        assert_eq!(out["unknownKey"], json!("kept"));
        assert_eq!(out["startupMode"], json!("folder"));
    }

    #[test]
    fn normalize_preserves_unknown_keys_and_newer_version() {
        // 向前相容契約:未知鍵留在 normalized 文件;較新版本號 typed 帶原值
        let (doc, s, w) = normalize(json!({
            "schemaVersion": 4,
            "futureKey": {"a": 1},
            "startupMode": "last"
        }));
        assert_eq!(doc["futureKey"], json!({"a": 1}));
        assert_eq!(doc["schemaVersion"], json!(4));
        assert_eq!(s.schema_version, 4);
        assert_eq!(s.startup_mode, StartupMode::Last);
        assert_eq!(w.len(), 1); // 新版本警告

        // 寫回管線(同 set_settings 的 merge(doc, typed)):不得抹掉未知鍵、不得降級版本
        let out = merge(doc, &s);
        assert_eq!(out["futureKey"], json!({"a": 1}));
        assert_eq!(out["schemaVersion"], json!(4));
        assert_eq!(out["startupMode"], json!("last"));
    }

    #[test]
    fn settings_write_roundtrip_keeps_unknown_keys_and_version() {
        // set_settings 寫回路徑的檔案級回歸:讀 v4 檔 → 改寫 → 未知鍵與版本仍在
        let path = tmp_path("forward-compat");
        fs::write(&path, r#"{"schemaVersion":4,"futureKey":1,"startupMode":"folder"}"#).unwrap();
        let text = fs::read_to_string(&path).unwrap();
        let raw: Value = serde_json::from_str(&text).unwrap();
        let (doc, cur, _) = normalize(migrate(raw));
        save_to(&path, &merge(doc, &cur)).unwrap();
        let re = fs::read_to_string(&path).unwrap();
        assert!(re.contains("\"schemaVersion\": 4"), "版本號不得降級: {re}");
        assert!(re.contains("futureKey"), "未知鍵不得丟失: {re}");
        let _ = fs::remove_file(&path);
    }

    #[test]
    fn save_to_atomic_bak_and_restore() {
        let p = tmp_path("atomic");
        save_to(&p, &json!({"v": 1})).expect("first save");
        assert!(p.exists());
        save_to(&p, &json!({"v": 2})).expect("second save");
        let mut bak = p.clone();
        bak.set_extension("json.bak");
        assert_eq!(
            fs::read_to_string(&bak).unwrap().contains("\"v\": 1"),
            true,
            "bak = 舊版"
        );
        assert!(fs::read_to_string(&p).unwrap().contains("\"v\": 2"));
        let _ = fs::remove_file(&p);
        let _ = fs::remove_file(&bak);
    }

    #[test]
    fn save_to_bad_dir_fails_with_reason() {
        // 父路徑被一個「檔案」佔住 → create_dir_all 必敗(不是被建目錄救回)
        let blocker = std::env::temp_dir().join("rmx-settings-test-blocker");
        fs::write(&blocker, "x").unwrap();
        let p = blocker.join("a.json");
        let e = save_to(&p, &json!({})).unwrap_err();
        assert!(!e.is_empty(), "錯誤訊息須帶原因");
        let _ = fs::remove_file(&blocker);
    }

    #[test]
    fn load_from_missing_file_is_clean_default() {
        let p = std::env::temp_dir().join("rmx-settings-test-missing-xyz.json");
        let (s, w) = load_from(&p);
        assert_eq!(s, Settings::default());
        assert!(w.is_empty());
    }

    #[test]
    fn load_from_corrupt_file_warns() {
        let p = tmp_path("corrupt");
        fs::write(&p, "not json{").unwrap();
        let (s, w) = load_from(&p);
        assert_eq!(s, Settings::default());
        assert_eq!(w.len(), 1);
        let _ = fs::remove_file(&p);
    }

    #[test]
    fn ui_font_family_normalizes() {
        // 合法字族名保留；null = 預設；非法字元/過長/非字串 → 預設 + warning
        let (_, s, w) = normalize(json!({"uiFontFamily": "Segoe UI"}));
        assert_eq!(s.ui_font_family.as_deref(), Some("Segoe UI"));
        assert!(w.is_empty());

        let (_, s, w) = normalize(json!({"uiFontFamily": null}));
        assert_eq!(s.ui_font_family, None);
        assert!(w.is_empty());

        for bad in [json!(123), json!("a\"b"), json!("a;b"), json!("a\\b"), json!("a{b"), json!("A".repeat(65))] {
            let (_, s, w) = normalize(json!({"uiFontFamily": bad}));
            assert_eq!(s.ui_font_family, None, "bad value {bad} 應回預設");
            assert_eq!(w.len(), 1, "bad value {bad} 應帶 warning");
        }
    }

    #[test]
    fn font_registry_names_map_to_css_families() {
        assert_eq!(
            font_family_from_registry_name("Segoe UI (TrueType)").as_deref(),
            Some("Segoe UI")
        );
        assert_eq!(
            font_family_from_registry_name("Segoe UI Bold (TrueType)").as_deref(),
            Some("Segoe UI")
        );
        assert_eq!(
            font_family_from_registry_name("Microsoft JhengHei & 震軟正黑體 (TrueType)").as_deref(),
            Some("Microsoft JhengHei")
        );
        assert_eq!(
            font_family_from_registry_name("IBM Plex Sans TC SemiBold (OpenType)").as_deref(),
            Some("IBM Plex Sans TC")
        );
        assert_eq!(font_family_from_registry_name("(TrueType)"), None);
    }
}
