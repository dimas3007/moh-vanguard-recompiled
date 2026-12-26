//! Window side of the player's input: reports keys, buttons, wheel and raw mouse motion to
//! hle/input.c (which owns the bindings) and follows its answers: capture the pointer, go fullscreen.
use std::time::{Duration, Instant};
use winit::event::{DeviceEvent, ElementState, MouseButton, MouseScrollDelta, WindowEvent};
use winit::dpi::PhysicalPosition;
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
    fn moh_host_pointer(fx: f32, fy: f32);
    fn moh_host_pointer_reset();
    fn moh_pointer_hide();
    fn moh_host_char(c: u32);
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

/// Answers of moh_host_capture.
const POINTER_FREE: i32 = 0;
const POINTER_PLAY: i32 = 2;

#[derive(PartialEq, Clone, Copy)]
enum Hold { Free, HiddenInside, Held }

pub struct WindowInput {
    pointer: i32,
    hold: Hold,
    inside: bool,
    focused: bool,
    focus_time: Instant,
    alt: bool,
}

impl WindowInput {
    pub fn new() -> Self {
        Self { pointer: POINTER_FREE, hold: Hold::Free, inside: true, focused: false, focus_time: Instant::now(), alt: false }
    }

    /// Once, after the window was made.
    pub fn attach(&mut self, win: &Window) {
        win.set_title(TITLE);
        if background_test() { show_inactive(win); }
        self.focused = !background_test() && win.has_focus();
        if unsafe { moh_cfg_int(c"fullscreen".as_ptr(), 1) } != 0 && !background_test() {
            win.set_fullscreen(Some(Fullscreen::Borderless(None)));
        }
    }

    fn set_pointer(&mut self, win: &Window, pointer: i32) {
        if pointer == self.pointer { return; }
        let left_play = self.pointer == POINTER_PLAY;
        self.pointer = pointer;
        unsafe { moh_host_pointer_reset() }
        if background_test() {
            let mode = match pointer { POINTER_FREE => "pointer free", POINTER_PLAY => "gameplay", _ => "menu" };
            win.set_title(&format!("{TITLE} | AUTOMATED TEST, no sound, do not play here | {mode}"));
            return;
        }
        // A menu opens with its pointer in the middle.
        if left_play && pointer != POINTER_FREE { centre(win); }
    }

    /// How Windows treats its pointer: held in the picture during play and in full screen, free in the
    /// menus of a window, so that the title bar, the borders and other windows can be reached.
    fn set_hold(&mut self, win: &Window) {
        if background_test() { return; }
        let hold = match self.pointer {
            POINTER_FREE => Hold::Free,
            POINTER_PLAY => Hold::Held,
            _ if win.fullscreen().is_some() => Hold::Held,
            _ => Hold::HiddenInside,
        };
        if hold == self.hold { return; }
        if hold == Hold::Held && window_being_moved() { return; } // play began: hold it after the button is let go
        self.hold = hold;
        win.set_cursor_visible(true); // winit takes back its own step of the ShowCursor counter
        if hold == Hold::Held {
            // Confined, not Locked: Windows updates the visibility only when the pointer can move.
            let _ = win.set_cursor_grab(CursorGrabMode::Confined);
            centre(win);
        } else {
            let _ = win.set_cursor_grab(CursorGrabMode::None);
        }
        show_pointer(hold != Hold::Held);
        if hold == Hold::HiddenInside { win.set_cursor_visible(false); } // over the picture only, not over the title bar
    }

    /// The pointer of Windows is not seen over the picture as long as the window has the focus; another
    /// program (Alt+Tab) or bind_free_mouse gives it back.
    pub fn update_capture(&mut self, win: &Window) {
        let want = if self.focused || background_test() { unsafe { moh_host_capture() } } else { POINTER_FREE };
        self.set_pointer(win, want);
        self.set_hold(win);
    }

    fn key(&mut self, win: &Window, key: i32, down: bool) {
        let ask = unsafe { moh_host_key(key, down as i32) };
        if ask & HOST_FULLSCREEN != 0 { toggle_fullscreen(win); }
        if self.focused { self.update_capture(win); }
    }

    /// Raw motion: mouse counts without the pointer speed and acceleration of Windows.
    pub fn device_event(&mut self, event: &DeviceEvent) {
        if let DeviceEvent::MouseMotion { delta: (dx, dy) } = event {
            if self.pointer == POINTER_PLAY { unsafe { moh_host_motion(*dx as f32, *dy as f32) } }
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
                self.update_capture(win);
            }
            // The arrow of the menus does not stay behind at the edge.
            // (Tests post their moves while the real pointer is elsewhere: Windows reports that it left.)
            WindowEvent::CursorLeft { .. } if !background_test() => {
                self.inside = false;
                unsafe { moh_pointer_hide() }
            }
            WindowEvent::CursorEntered { .. } => self.inside = true,
            // winit renews the limits of the pointer only when it is told to.
            WindowEvent::Resized(_) | WindowEvent::Moved(_) if self.focused && self.hold == Hold::Held => {
                let _ = win.set_cursor_grab(CursorGrabMode::Confined);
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
                if !down && !self.inside { unsafe { moh_pointer_hide() } } // a volume bar was dragged out of the window
            }
            // The hidden pointer of Windows moves the arrow of the menus.
            WindowEvent::CursorMoved { position, .. } if self.pointer != POINTER_FREE && self.pointer != POINTER_PLAY => {
                let size = win.inner_size();
                let r = crate::present::picture(size.width, size.height);
                unsafe { moh_host_pointer((position.x as f32 - r[0]) / r[2].max(1.0), (position.y as f32 - r[1]) / r[3].max(1.0)) }
            }
            WindowEvent::KeyboardInput { event, .. } => {
                if event.state == ElementState::Pressed {
                    for c in event.text.iter().flat_map(|t| t.chars()) { unsafe { moh_host_char(c as u32) } }
                }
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

/// Show or hide the pointer over the window. Not winit's set_cursor_visible: it applies only
/// after a mouse move inside the window, so the pointer was still there after Alt+Tab.
fn show_pointer(show: bool) {
    #[link(name = "user32")]
    extern "system" {
        fn ShowCursor(show: i32) -> i32;
    }
    unsafe {
        // Exactly 0 or -1: winit hides the pointer with a single step.
        let want = if show { 0 } else { -1 };
        let mut n = ShowCursor(1);
        while n < want { n = ShowCursor(1); }
        while n > want { n = ShowCursor(0); }
    }
}

/// The player drags the title bar or a border.
fn window_being_moved() -> bool {
    #[repr(C)]
    #[derive(Default)]
    struct Info { size: u32, flags: u32, windows: [isize; 6], caret: [i32; 4] }
    #[link(name = "user32")]
    extern "system" {
        fn GetGUIThreadInfo(thread: u32, info: *mut Info) -> i32;
    }
    #[link(name = "kernel32")]
    extern "system" {
        fn GetCurrentThreadId() -> u32;
    }
    const IN_MOVE_SIZE: u32 = 2;
    let mut info = Info { size: std::mem::size_of::<Info>() as u32, ..Default::default() };
    unsafe { GetGUIThreadInfo(GetCurrentThreadId(), &mut info) != 0 && info.flags & IN_MOVE_SIZE != 0 }
}

fn centre(win: &Window) {
    let size = win.inner_size();
    let _ = win.set_cursor_position(PhysicalPosition::new(size.width / 2, size.height / 2));
}

fn toggle_fullscreen(win: &Window) {
    let full = win.fullscreen().is_some();
    win.set_fullscreen(if full { None } else { Some(Fullscreen::Borderless(None)) });
    if background_test() { show_inactive(win); } // winit has set the styles again
}
