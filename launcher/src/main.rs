#![windows_subsystem = "windows"]
//! The window before the game: the player chooses the disc image, the settings and the keys, then plays.
//! The game itself (moh_vanguard.exe, beside this program) checks the disc and names the defaults, so
//! those rules exist once.
mod ini;

use std::fs::{self, File};
use std::os::windows::process::CommandExt;
use std::path::PathBuf;
use std::process::{Command, Stdio};
use std::sync::Mutex;
use tauri::{AppHandle, Emitter, Manager, State};
use tauri_plugin_dialog::DialogExt;

const NO_CONSOLE: u32 = 0x0800_0000;

struct Launcher {
    dir: PathBuf,
    template: Mutex<String>,
    ini: Mutex<()>, // one writer at a time
    running: Mutex<bool>,
}

impl Launcher {
    fn game(&self) -> PathBuf { self.dir.join("moh_vanguard.exe") }
    fn ini_path(&self) -> PathBuf { self.dir.join("moh.ini") }

    fn ask_game(&self, args: &[&str]) -> Result<(bool, String), String> {
        let out = Command::new(self.game()).args(args).current_dir(&self.dir).creation_flags(NO_CONSOLE).output()
            .map_err(|e| format!("moh_vanguard.exe cannot be started: {e}. Unpack the whole ZIP file into one folder; \
                                  if an antivirus program removed the file, allow it there."))?;
        Ok((out.status.success(), String::from_utf8_lossy(&out.stdout).into_owned()))
    }

    fn template(&self) -> Result<String, String> {
        let mut t = self.template.lock().unwrap();
        if t.is_empty() {
            let (ok, out) = self.ask_game(&["--print-ini"])?;
            if !ok || ini::defaults(&out).is_empty() {
                return Err("moh_vanguard.exe does not work on this PC. Unpack the ZIP file again; the game needs a 64-bit \
                            Windows 10 (1903) or newer.".into());
            }
            *t = out.replace("\r\n", "\n");
        }
        Ok(t.clone())
    }

    fn read_ini(&self) -> Result<String, String> {
        match fs::read(self.ini_path()) {
            Ok(b) => Ok(ini::decode(&b)),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => self.template(),
            Err(e) => Err(format!("moh.ini cannot be read: {e}")),
        }
    }

    fn save(&self, key: &str, value: Option<&str>) -> Result<(), String> {
        let _one = self.ini.lock().unwrap();
        if value.is_some_and(|v| v.contains(['\n', '\r', '"'])) { return Err("This value cannot be saved.".into()); }
        let defaults = ini::defaults(&self.template()?);
        let default = defaults.iter().find(|(k, _)| k == key).map(|(_, v)| v.clone()).ok_or("There is no such setting.")?;
        let value = value.filter(|v| *v != default);
        let text = ini::set(&self.read_ini()?, key, value, &default);
        // A file in another encoding cannot be kept as it is: keep a copy.
        if fs::read(self.ini_path()).is_ok_and(|b| std::str::from_utf8(&b).is_err()) {
            let _ = fs::copy(self.ini_path(), self.dir.join("moh.ini.bak"));
        }
        let new = self.dir.join("moh.ini.new");
        fs::write(&new, text).and_then(|_| fs::rename(&new, self.ini_path()))
            .map_err(|e| format!("The settings cannot be saved in {}: {e}. Move the folder to a place you can write to, \
                                  not Program Files.", self.dir.display()))
    }

    fn check(&self, path: &str) -> Result<(), String> {
        let (ok, out) = self.ask_game(&["--check-disc", path])?;
        if ok { return Ok(()); }
        let why = out.lines().filter(|l| !l.starts_with("[ISO]")).collect::<Vec<_>>().join("\n");
        Err(if why.trim().is_empty() { "The disc image cannot be checked.".into() } else { why.trim().into() })
    }
}

#[derive(serde::Serialize)]
struct Settings {
    version: &'static str,
    folder: String,
    running: bool,
    defaults: Vec<(String, String)>,
    values: Vec<(String, String)>,
}

#[tauri::command(async)]
fn load(l: State<Launcher>) -> Result<Settings, String> {
    Ok(Settings {
        version: env!("CARGO_PKG_VERSION"),
        folder: l.dir.display().to_string(),
        running: *l.running.lock().unwrap(),
        defaults: ini::defaults(&l.template()?),
        values: ini::values(&l.read_ini()?),
    })
}

#[tauri::command(async)]
fn save(l: State<Launcher>, key: String, value: Option<String>) -> Result<(), String> { l.save(&key, value.as_deref()) }

#[tauri::command(async)]
fn check_disc(l: State<Launcher>, path: String) -> Result<(), String> { l.check(&path) }

/// Checks an image and remembers it.
#[tauri::command(async)]
fn use_disc(l: State<Launcher>, path: String) -> Result<(), String> {
    l.check(&path)?;
    l.save("iso", Some(&path))
}

#[tauri::command(async)]
fn pick_disc(app: AppHandle) -> Option<String> {
    let mut d = app.dialog().file().set_title("Choose your disc image").add_filter("Disc image", &["iso"]).add_filter("All files", &["*"]);
    if let Some(w) = app.get_webview_window("main") { d = d.set_parent(&w); }
    d.blocking_pick_file().and_then(|f| f.into_path().ok()).map(|p| p.display().to_string())
}

#[tauri::command(async)]
fn play(app: AppHandle, l: State<Launcher>) -> Result<(), String> {
    let mut running = l.running.lock().unwrap();
    if *running || exists("MohVanguardRecomp.Game") { return Err("The game is already running.".into()); }
    let mut cmd = Command::new(l.game());
    cmd.current_dir(&l.dir).creation_flags(NO_CONSOLE).stdin(Stdio::null()).stdout(Stdio::null()).stderr(Stdio::null());
    if let Ok(log) = File::create(l.dir.join("moh.log")) {
        if let Ok(both) = log.try_clone() { cmd.stdout(log).stderr(both); }
    }
    let mut child = cmd.spawn().map_err(|e| format!("The game cannot be started: {e}"))?;
    *running = true;
    drop(running);
    if let Some(w) = app.get_webview_window("main") { let _ = w.minimize(); }
    std::thread::spawn(move || {
        let ok = child.wait().map(|s| s.success()).unwrap_or(false);
        *app.state::<Launcher>().running.lock().unwrap() = false;
        if let Some(w) = app.get_webview_window("main") {
            let _ = w.unminimize();
            let _ = w.set_focus();
        }
        let _ = app.emit("game-ended", ok);
    });
    Ok(())
}

#[tauri::command(async)]
fn open_folder(l: State<Launcher>) { let _ = Command::new("explorer.exe").arg(&l.dir).spawn(); }

#[link(name = "kernel32")]
extern "system" {
    fn CreateMutexA(security: *const u8, owner: i32, name: *const std::ffi::c_char) -> isize;
    fn OpenMutexA(access: u32, inherit: i32, name: *const std::ffi::c_char) -> isize;
    fn CloseHandle(handle: isize) -> i32;
}
/// Does a program hold the mutex of this name? The game has one while it runs (src/main.c).
fn exists(name: &str) -> bool {
    const SYNCHRONIZE: u32 = 0x0010_0000;
    let name = std::ffi::CString::new(name).unwrap();
    unsafe {
        let h = OpenMutexA(SYNCHRONIZE, 0, name.as_ptr());
        h != 0 && { CloseHandle(h); true }
    }
}

fn main() {
    if exists("MohVanguardRecomp.Launcher") { return; } // one window is enough
    unsafe { CreateMutexA(std::ptr::null(), 0, c"MohVanguardRecomp.Launcher".as_ptr()) };
    let dir = std::env::var_os("MOH_GAME_DIR").map(PathBuf::from) // for development
        .or_else(|| std::env::current_exe().ok().and_then(|p| p.parent().map(PathBuf::from)))
        .unwrap_or_else(|| ".".into());
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .manage(Launcher { dir, template: Mutex::default(), ini: Mutex::default(), running: Mutex::default() })
        .invoke_handler(tauri::generate_handler![load, save, check_disc, use_disc, pick_disc, play, open_folder])
        .run(tauri::generate_context!())
        .expect("the launcher window cannot be opened (WebView2 is missing?)");
}
