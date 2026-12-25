//! Window side of the player's input: reports keys, buttons, wheel and raw mouse motion to
//! hle/input.c (which owns the bindings) and follows its answers: capture the pointer, go fullscreen.
use std::time::{Duration, Instant};
use winit::event::{DeviceEvent, ElementState, MouseButton, MouseScrollDelta, WindowEvent};
use winit::event_loop::{DeviceEvents, EventLoop};
use winit::keyboard::{KeyCode, PhysicalKey};
use winit::window::{CursorGrabMode, Fullscreen, Window};

extern "C" {
    fn moh_host_key(key: i32, down: i32) -> i32;
    fn moh_host_wheel(notches: f32);
    fn moh_host_motion(dx: f32, dy: f32);
    fn moh_host_release_all();
    fn moh_host_focus_lost();
    fn moh_host_capture() -> i32;
    fn moh_cfg_int(name: *const std::ffi::c_char, def: i32) -> i32;
}

const HOST_FULLSCREEN: i32 = 1;
const TITLE: &str = "Medal of Honor: Vanguard";

/// MOH_WINDOW_BACKGROUND=1 (automated tests): open the window without taking the focus and never
/// grab the cursor. The title then says which key map is active.
pub fn background_test() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var("MOH_WINDOW_BACKGROUND").map_or(false, |v| v == "1"))
}

/// Windows virtual key code of the key at this position of a US keyboard, so that WASD stays in
/// place on other layouts.
fn vk(code: KeyCode) -> i32 {
    use KeyCode::*;
    match code {
        KeyA => 0x41, KeyB => 0x42, KeyC => 0x43, KeyD => 0x44, KeyE => 0x45, KeyF => 0x46, KeyG => 0x47,
        KeyH => 0x48, KeyI => 0x49, KeyJ => 0x4A, KeyK => 0x4B, KeyL => 0x4C, KeyM => 0x4D, KeyN => 0x4E,
        KeyO => 0x4F, KeyP => 0x50, KeyQ => 0x51, KeyR => 0x52, KeyS => 0x53, KeyT => 0x54, KeyU => 0x55,
        KeyV => 0x56, KeyW => 0x57, KeyX => 0x58, KeyY => 0x59, KeyZ => 0x5A,
        Digit0 => 0x30, Digit1 => 0x31, Digit2 => 0x32, Digit3 => 0x33, Digit4 => 0x34,
        Digit5 => 0x35, Digit6 => 0x36, Digit7 => 0x37, Digit8 => 0x38, Digit9 => 0x39,
        F1 => 0x70, F2 => 0x71, F3 => 0x72, F4 => 0x73, F5 => 0x74, F6 => 0x75,
        F7 => 0x76, F8 => 0x77, F9 => 0x78, F10 => 0x79, F11 => 0x7A, F12 => 0x7B,
        Space => 0x20, Enter | NumpadEnter => 0x0D, Escape => 0x1B, Tab => 0x09, Backspace => 0x08, CapsLock => 0x14,
        ShiftLeft => 0xA0, ShiftRight => 0xA1, ControlLeft => 0xA2, ControlRight => 0xA3, AltLeft => 0xA4, AltRight => 0xA5,
        ArrowLeft => 0x25, ArrowUp => 0x26, ArrowRight => 0x27, ArrowDown => 0x28,
        Insert => 0x2D, Delete => 0x2E, Home => 0x24, End => 0x23, PageUp => 0x21, PageDown => 0x22,
        Minus => 0xBD, Equal => 0xBB, Comma => 0xBC, Period => 0xBE, Slash => 0xBF, Semicolon => 0xBA,
        Quote => 0xDE, Backquote => 0xC0, Backslash => 0xDC, BracketLeft => 0xDB, BracketRight => 0xDD,
        Numpad0 => 0x60, Numpad1 => 0x61, Numpad2 => 0x62, Numpad3 => 0x63, Numpad4 => 0x64,
        Numpad5 => 0x65, Numpad6 => 0x66, Numpad7 => 0x67, Numpad8 => 0x68, Numpad9 => 0x69,
        NumpadAdd => 0x6B, NumpadSubtract => 0x6D, NumpadMultiply => 0x6A, NumpadDivide => 0x6F, NumpadDecimal => 0x6E,
        _ => 0,
    }
}

/// MOH_RAW_BACKGROUND=1 (automated test): report raw mouse motion to the background window too, so
/// that the test can compare real WM_INPUT counts with the view angle.
pub fn listen(event_loop: &EventLoop<()>) {
    if background_test() && std::env::var("MOH_RAW_BACKGROUND").map_or(false, |v| v == "1") {
        event_loop.listen_device_events(DeviceEvents::Always);
    }
}

pub struct WindowInput {
    captured: bool,
    focused: bool,
    focus_time: Instant,
    alt: bool,
}

impl WindowInput {
    pub fn new() -> Self {
        Self { captured: false, focused: !background_test(), focus_time: Instant::now(), alt: false }
    }

    /// Once, after the window was made.
    pub fn attach(&mut self, win: &Window) {
        win.set_title(TITLE);
        if background_test() { show_inactive(win); }
        if unsafe { moh_cfg_int(c"fullscreen".as_ptr(), 0) } != 0 && !background_test() {
            win.set_fullscreen(Some(Fullscreen::Borderless(None)));
        }
    }

    fn set_capture(&mut self, win: &Window, on: bool) {
        if on == self.captured { return; }
        self.captured = on;
        if background_test() {
            win.set_title(&format!("{TITLE} | {}", if on { "gameplay" } else { "menu" }));
            return;
        }
        if on {
            if win.set_cursor_grab(CursorGrabMode::Locked).is_err() {
                let _ = win.set_cursor_grab(CursorGrabMode::Confined);
            }
        } else {
            let _ = win.set_cursor_grab(CursorGrabMode::None);
        }
        win.set_cursor_visible(!on);
    }

    /// Follow the game: hold the pointer while playing, give it back in menus and pause.
    pub fn update_capture(&mut self, win: &Window) {
        let want = (self.focused || background_test()) && unsafe { moh_host_capture() } != 0;
        self.set_capture(win, want);
    }

    fn key(&mut self, win: &Window, key: i32, down: bool) {
        let ask = unsafe { moh_host_key(key, down as i32) };
        if ask & HOST_FULLSCREEN != 0 { toggle_fullscreen(win); }
        if self.focused { self.update_capture(win); }
    }

    /// Raw motion: mouse counts without the pointer speed and acceleration of Windows.
    pub fn device_event(&mut self, event: &DeviceEvent) {
        if let DeviceEvent::MouseMotion { delta: (dx, dy) } = event {
            if self.captured { unsafe { moh_host_motion(*dx as f32, *dy as f32) } }
        }
    }

    pub fn window_event(&mut self, win: &Window, event: &WindowEvent) {
        match event {
            WindowEvent::Focused(true) => {
                if background_test() { println!("[WINDOW] the background window was activated"); }
                self.focused = true;
                self.focus_time = Instant::now();
            }
            WindowEvent::Focused(false) => {
                // Key-up events go to the other window from now on.
                self.alt = false;
                unsafe { moh_host_release_all() }
                if self.focused { unsafe { moh_host_focus_lost() } }
                self.focused = false;
                self.set_capture(win, false);
            }
            WindowEvent::MouseWheel { delta, .. } => {
                let notches = match delta {
                    MouseScrollDelta::LineDelta(_, y) => *y,
                    MouseScrollDelta::PixelDelta(p) => p.y as f32 / 120.0,
                };
                unsafe { moh_host_wheel(notches) }
            }
            WindowEvent::MouseInput { state, button, .. } => {
                let down = *state == ElementState::Pressed;
                // The click that brings the window to the front is not a shot.
                if down && self.focus_time.elapsed() < Duration::from_millis(100) { return; }
                let key = match button {
                    MouseButton::Left => 1,
                    MouseButton::Right => 2,
                    MouseButton::Middle => 4,
                    MouseButton::Back => 5,
                    MouseButton::Forward => 6,
                    _ => return,
                };
                self.key(win, key, down);
            }
            WindowEvent::KeyboardInput { event, .. } => {
                if event.repeat { return; }
                let down = event.state == ElementState::Pressed;
                if let PhysicalKey::Code(code) = event.physical_key {
                    if matches!(code, KeyCode::AltLeft | KeyCode::AltRight) { self.alt = down; }
                    if code == KeyCode::Enter && down && self.alt {
                        toggle_fullscreen(win);
                        return;
                    }
                    self.key(win, vk(code), down);
                }
            }
            _ => {}
        }
    }
}

/// Tests: show the window below the others and disabled. Windows looks for another window to activate when
/// the one in front closes or is minimized, and took this one in spite of WS_EX_NOACTIVATE. It never takes
/// a disabled window, which still receives the posted messages of the tests.
fn show_inactive(win: &Window) {
    use winit::raw_window_handle::{HasWindowHandle, RawWindowHandle};
    #[link(name = "user32")]
    extern "system" {
        fn GetWindowLongPtrW(h: isize, i: i32) -> isize;
        fn SetWindowLongPtrW(h: isize, i: i32, v: isize) -> isize;
        fn EnableWindow(h: isize, on: i32) -> i32;
        fn SetWindowPos(h: isize, after: isize, x: i32, y: i32, w: i32, hh: i32, flags: u32) -> i32;
    }
    let Ok(RawWindowHandle::Win32(h)) = win.window_handle().map(|h| h.as_raw()) else { return win.set_visible(true) };
    let h = h.hwnd.get();
    const EXSTYLE: i32 = -20;
    const NOACTIVATE: isize = 0x0800_0000;
    const BOTTOM: isize = 1;
    const NOSIZE_NOMOVE_NOACTIVATE_SHOW: u32 = 0x1 | 0x2 | 0x10 | 0x40;
    unsafe {
        EnableWindow(h, 0);
        SetWindowLongPtrW(h, EXSTYLE, GetWindowLongPtrW(h, EXSTYLE) | NOACTIVATE);
        SetWindowPos(h, BOTTOM, 0, 0, 0, 0, NOSIZE_NOMOVE_NOACTIVATE_SHOW);
    }
}

fn toggle_fullscreen(win: &Window) {
    let full = win.fullscreen().is_some();
    win.set_fullscreen(if full { None } else { Some(Fullscreen::Borderless(None)) });
    if background_test() { show_inactive(win); } // winit has set the styles again
}
