//! engine exe 尋找 + spawn 進 kill-on-close job — UI 退出(含 crash)= engine 跟著結束。

use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::OnceLock;

use tauri::AppHandle;

use std::os::windows::io::AsRawHandle;
use std::os::windows::process::CommandExt;

const CREATE_NEW_PROCESS_GROUP: u32 = 0x0000_0200;
const DETACHED_PROCESS: u32 = 0x0000_0008;

#[link(name = "kernel32")]
unsafe extern "system" {
    fn CreateJobObjectW(attrs: *const core::ffi::c_void, name: *const u16) -> *mut core::ffi::c_void;
    fn CloseHandle(h: *mut core::ffi::c_void) -> i32;
    fn SetInformationJobObject(
        h: *mut core::ffi::c_void,
        info_class: i32,
        info: *const core::ffi::c_void,
        len: u32,
    ) -> i32;
    fn AssignProcessToJobObject(h: *mut core::ffi::c_void, process: *mut core::ffi::c_void) -> i32;
}

const JOB_OBJECT_EXTENDED_LIMIT_INFORMATION: i32 = 9;
const JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE: u32 = 0x0000_2000;

/// app 生命週期共享的 job:handle 存 static 不關 —— app 活著 job 活著,
/// app 退出(含 crash/工作管理員結束)handle 收 = job 內 engine 全滅。
static JOB: OnceLock<isize> = OnceLock::new();

fn kill_on_close_job() -> Option<isize> {
    if let Some(h) = JOB.get() {
        return Some(*h);
    }
    unsafe {
        let job = CreateJobObjectW(std::ptr::null(), std::ptr::null());
        if job.is_null() {
            return None;
        }
        // JOBOBJECT_EXTENDED_LIMIT_INFORMATION(x64 sizeof = 144,須精確否則
        // SetInformationJobObject 回 ERROR_BAD_LENGTH);LimitFlags 在 offset 16
        // (兩個 i64 之後);歸零緩衝只設 KILL_ON_JOB_CLOSE
        let mut info = [0u8; 144];
        let flags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        info[16..20].copy_from_slice(&flags.to_le_bytes());
        if SetInformationJobObject(
            job,
            JOB_OBJECT_EXTENDED_LIMIT_INFORMATION,
            info.as_ptr().cast(),
            info.len() as u32,
        ) == 0
        {
            CloseHandle(job);
            return None;
        }
        match JOB.set(job as isize) {
            Ok(()) => Some(job as isize),
            // 輸家(併發同時通過前述 get 檢查):關掉自己的 handle,回傳贏家的,
            // 避免 job 重複建立與 handle 洩漏
            Err(_) => {
                CloseHandle(job);
                JOB.get().copied()
            }
        }
    }
}

/// dev 候選只在 debug build 存在:release 版的 dev 路徑是編譯機上的絕對路徑,
/// 若該目錄還在就永遠贏過安裝目錄(2026-12-02 regression)。
fn engine_candidates(
    debug_build: bool,
    exe_dir: Option<&Path>,
    manifest_dir: &Path,
) -> Vec<PathBuf> {
    let mut v = Vec::new();
    if debug_build {
        v.push(manifest_dir.join("../engine/build/Release/roudamix-engine.exe"));
    }
    if let Some(dir) = exe_dir {
        v.push(dir.join("roudamix-engine.exe"));
    }
    v
}

fn candidates() -> Vec<PathBuf> {
    // dev 覆寫僅限 debug build:release 版接受 env 覆寫 = 同 user 自傷面
    // (稽核 run-1 hardening)。debug 下 cargo 與手動驗證仍可用。
    let override_path = match cfg!(debug_assertions) {
        true => std::env::var("ROUDAMIX_ENGINE_EXE").ok().map(PathBuf::from),
        false => None,
    };
    let exe_dir = std::env::current_exe()
        .ok()
        .and_then(|exe| exe.parent().map(Path::to_path_buf));
    let mut v: Vec<PathBuf> = override_path.into_iter().collect();
    v.extend(engine_candidates(
        cfg!(debug_assertions),
        exe_dir.as_deref(),
        Path::new(env!("CARGO_MANIFEST_DIR")),
    ));
    v
}

pub fn engine_exe_path() -> Option<PathBuf> {
    resolve_engine_exe(candidates())
}

fn resolve_engine_exe(candidates: Vec<PathBuf>) -> Option<PathBuf> {
    candidates.into_iter().find(|p| p.is_file())
}

pub fn spawn_supervised(app: &AppHandle, ipc: &crate::protocol::IpcChannel) -> std::io::Result<()> {
    let exe = engine_exe_path().ok_or_else(|| {
        std::io::Error::new(std::io::ErrorKind::NotFound, "roudamix-engine.exe not found")
    })?;
    let registry = crate::portable::app_data_dir(app)
        .map_err(|e| std::io::Error::new(std::io::ErrorKind::Other, e.to_string()))?
        .join("vst-registry.json");
    let spawned = Command::new(&exe)
        // engine 與其 worker 共用；OsStr 保留非 ASCII Windows 使用者路徑。
        .env("ROUDAMIX_VST_REGISTRY", registry)
        // #16:per-launch pipe 名稱與認證秘密 —— spawn env 是受保護通道
        // (跨 principal 讀他人進程 env 需 PROCESS_VM_READ;同 user 不在威脅模型)。
        .env("ROUDAMIX_IPC_PIPE", &ipc.pipe_name)
        .env("ROUDAMIX_IPC_SECRET", ipc.secret_hex())
        // 稽核 run-1 hardening:editor owner HWND 釘 bridge pid 用
        .env("ROUDAMIX_BRIDGE_PID", std::process::id().to_string())
        .creation_flags(DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP)
        .spawn()?;
    // 進 job(app 退出 = engine 結束)。engine 已在別的 job(沙箱/測試環境)會失敗
    // —— 降級為不管控,engine 至少能用
    if let Some(job) = kill_on_close_job() {
        unsafe {
            let _ = AssignProcessToJobObject(
                job as *mut core::ffi::c_void,
                spawned.as_raw_handle() as *mut core::ffi::c_void,
            );
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn scratch(name: &str) -> PathBuf {
        let dir =
            std::env::temp_dir().join(format!("roudamix-spawn-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn touch(path: &Path) {
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        std::fs::write(path, b"").unwrap();
    }

    fn dev_exe(repo: &Path) -> PathBuf {
        repo.join("../engine/build/Release/roudamix-engine.exe")
    }

    #[test]
    fn release_ignores_dev_tree_even_when_both_exist() {
        let root = scratch("release-both");
        let install = root.join("install");
        let repo = root.join("repo");
        touch(&install.join("roudamix-engine.exe"));
        touch(&dev_exe(&repo));
        let found = resolve_engine_exe(engine_candidates(false, Some(&install), &repo));
        assert_eq!(found, Some(install.join("roudamix-engine.exe")));
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn release_candidates_only_reference_install_dir() {
        let install = Path::new("C:/Program Files/RoudaMix");
        let repo = Path::new("D:/src/rouda/engine-path/src-tauri");
        assert_eq!(
            engine_candidates(false, Some(install), repo),
            vec![install.join("roudamix-engine.exe")]
        );
    }

    #[test]
    fn debug_prefers_dev_tree_over_install_dir() {
        let root = scratch("debug-both");
        let install = root.join("install");
        let repo = root.join("repo");
        touch(&install.join("roudamix-engine.exe"));
        touch(&dev_exe(&repo));
        let found = resolve_engine_exe(engine_candidates(true, Some(&install), &repo));
        assert_eq!(found, Some(dev_exe(&repo)));
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn debug_falls_back_to_install_dir_without_dev_build() {
        let root = scratch("debug-fallback");
        let install = root.join("install");
        let repo = root.join("repo");
        touch(&install.join("roudamix-engine.exe"));
        let found = resolve_engine_exe(engine_candidates(true, Some(&install), &repo));
        assert_eq!(found, Some(install.join("roudamix-engine.exe")));
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn missing_exe_resolves_to_none() {
        let root = scratch("missing");
        assert_eq!(
            resolve_engine_exe(engine_candidates(false, Some(&root), &root)),
            None
        );
        std::fs::remove_dir_all(&root).unwrap();
    }
}
