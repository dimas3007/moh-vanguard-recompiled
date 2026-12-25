mod gpu;
mod gs_hw;
mod present;

use present::GpuState;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use winit::application::ApplicationHandler;
use winit::dpi::PhysicalSize;
use winit::event::{DeviceEvent, DeviceId, ElementState, MouseButton, MouseScrollDelta, WindowEvent};
use winit::event_loop::{ActiveEventLoop, ControlFlow, EventLoop};
use winit::keyboard::{KeyCode, PhysicalKey};
use winit::window::{CursorGrabMode, Fullscreen, Window, WindowId};

#[repr(C)]
pub struct MohFpsInput {
    pub mouse_dx: f32,
    pub mouse_dy: f32,
    pub sensitivity_hip: f32,
    pub sensitivity_ads: f32,
    pub raw_aim_active: i32,
    pub pad_buttons: u16,
    pub lx: f32,
    pub ly: f32,
    pub rx: f32,
    pub ry: f32,
}

type FrameCallback = extern "C" fn(*mut u32, *mut i32, *mut i32);

extern "C" {
    fn moh_input_in_gameplay() -> i32;
    fn gs_hw_enable(on: i32);
}

static RUNNING: AtomicBool = AtomicBool::new(false);

struct MohApp {
    gpu: Option<GpuState>,
    _fb_cb: FrameCallback,
    input: *mut MohFpsInput,
    keys_wasd: [bool; 4],
    keys_look: [bool; 4],
    mouse_captured: bool,
    /// F1 or middle click gave the cursor back during gameplay: no automatic capture until the
    /// next pause or menu.
    cursor_freed: bool,
    focused: bool,
    fullscreen: bool,
    wheel_pulse_frames: u8,
    wheel_bit: u16,
}

// DualShock 2 button bits as used by MohFpsInput.pad_buttons (active-high here; the HLE pad
// code inverts them): SELECT L3 R3 START UP RIGHT DOWN LEFT L2 R2 L1 R1 TRI CIRCLE CROSS SQUARE.
const PAD_SELECT: u16 = 1 << 0;
const PAD_L3: u16 = 1 << 1;
const PAD_R3: u16 = 1 << 2;
const PAD_START: u16 = 1 << 3;
const PAD_UP: u16 = 1 << 4;
const PAD_RIGHT: u16 = 1 << 5;
const PAD_DOWN: u16 = 1 << 6;
const PAD_LEFT: u16 = 1 << 7;
const PAD_R2: u16 = 1 << 9;
const PAD_L1: u16 = 1 << 10;
const PAD_R1: u16 = 1 << 11;
const PAD_TRIANGLE: u16 = 1 << 12;
const PAD_CIRCLE: u16 = 1 << 13;
const PAD_CROSS: u16 = 1 << 14;
const PAD_SQUARE: u16 = 1 << 15;

/// Keyboard -> pad button, for the game's default controller layout: L1 aim, R1 fire, L2/L3
/// sprint, R2 grenade, R3 melee, CROSS reload/use, SQUARE crouch, TRIANGLE jump, CIRCLE change
/// weapon, START pause. The menus show the PS2 button for each action, so
/// the menu keys stand for buttons: Enter/Space/click X, C circle, Esc/right click triangle, R square.
/// WASD always drive the left stick; with the cursor free (menus) they also press the D-pad.
fn key_bit(code: KeyCode, captured: bool) -> u16 {
    if captured {
        match code {
            KeyCode::Space => return PAD_TRIANGLE,
            KeyCode::Escape | KeyCode::Enter | KeyCode::NumpadEnter => return PAD_START,
            KeyCode::KeyR | KeyCode::KeyE | KeyCode::KeyF => return PAD_CROSS,
            KeyCode::KeyC | KeyCode::ControlLeft => return PAD_SQUARE,
            KeyCode::KeyQ => return PAD_CIRCLE,
            _ => {}
        }
    }
    match code {
        KeyCode::KeyP => PAD_START,
        KeyCode::Tab => PAD_SELECT,
        KeyCode::Enter | KeyCode::NumpadEnter | KeyCode::Space => PAD_CROSS,
        KeyCode::Escape | KeyCode::Backspace => PAD_TRIANGLE,
        KeyCode::KeyC => PAD_CIRCLE,
        KeyCode::KeyR => PAD_SQUARE,
        KeyCode::KeyG => PAD_R2,
        KeyCode::ShiftLeft => PAD_L3,
        KeyCode::KeyV => PAD_R3,
        KeyCode::Digit1 => PAD_UP,
        KeyCode::Digit2 => PAD_RIGHT,
        KeyCode::Digit3 => PAD_DOWN,
        KeyCode::Digit4 => PAD_LEFT,
        // Captured (FPS) mode: arrows are keyboard look on the right stick instead.
        KeyCode::ArrowUp if !captured => PAD_UP,
        KeyCode::ArrowRight if !captured => PAD_RIGHT,
        KeyCode::ArrowDown if !captured => PAD_DOWN,
        KeyCode::ArrowLeft if !captured => PAD_LEFT,
        KeyCode::KeyW if !captured => PAD_UP,
        KeyCode::KeyD if !captured => PAD_RIGHT,
        KeyCode::KeyS if !captured => PAD_DOWN,
        KeyCode::KeyA if !captured => PAD_LEFT,
        _ => 0,
    }
}

/// MOH_WINDOW_BACKGROUND=1 (automated tests): open the window without taking the focus and never
/// grab the cursor, but switch between the menu and gameplay key maps as usual.
fn background_test() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var("MOH_WINDOW_BACKGROUND").map_or(false, |v| v == "1"))
}

impl MohApp {
    /// Drop every held input (focus loss, capture toggle) so no key stays stuck down.
    fn release_all(&mut self) {
        self.keys_wasd = [false; 4];
        self.keys_look = [false; 4];
        self.wheel_bit = 0;
        self.wheel_pulse_frames = 0;
        if !self.input.is_null() {
            unsafe {
                (*self.input).pad_buttons = 0;
                (*self.input).lx = 0.0;
                (*self.input).ly = 0.0;
                (*self.input).rx = 0.0;
                (*self.input).ry = 0.0;
                (*self.input).mouse_dx = 0.0;
                (*self.input).mouse_dy = 0.0;
            }
        }
    }

    /// Short button pulse (mouse wheel): held for a few presenter frames, then released.
    fn pulse(&mut self, bit: u16) {
        if self.input.is_null() { return; }
        unsafe {
            if self.wheel_bit != 0 { (*self.input).pad_buttons &= !self.wheel_bit; }
            (*self.input).pad_buttons |= bit;
        }
        self.wheel_bit = bit;
        self.wheel_pulse_frames = 6;
    }

    fn set_fps_capture(&mut self, enable: bool) {
        if let Some(gpu) = &self.gpu {
            if background_test() {
                gpu.window.set_title(if enable { "Medal of Honor: Vanguard | gameplay" } else { "Medal of Honor: Vanguard | menu" });
            } else if enable {
                if gpu.window.set_cursor_grab(CursorGrabMode::Locked).is_err() {
                    let _ = gpu.window.set_cursor_grab(CursorGrabMode::Confined);
                }
                gpu.window.set_cursor_visible(false);
                gpu.window.set_title("Medal of Honor: Vanguard | Esc: Pause | F1: Free the mouse | F11: Fullscreen");
            } else {
                let _ = gpu.window.set_cursor_grab(CursorGrabMode::None);
                gpu.window.set_cursor_visible(true);
                gpu.window.set_title("Medal of Honor: Vanguard | X = Enter or click | O = C | Triangle = Esc | Square = R | F11: Fullscreen");
            }
            self.mouse_captured = enable;
        }
        // WASD switch between D-pad and stick-only with the mode: start clean.
        self.release_all();
    }

    /// F1 / middle click.
    fn toggle_capture(&mut self) {
        self.cursor_freed = self.mouse_captured;
        self.set_fps_capture(!self.mouse_captured);
    }

    /// Follow the game: grab the mouse in gameplay, give it back in menus and pause.
    fn update_capture(&mut self) {
        let playing = unsafe { moh_input_in_gameplay() } != 0;
        if !playing {
            self.cursor_freed = false;
            if self.mouse_captured { self.set_fps_capture(false); }
        } else if (self.focused || background_test()) && !self.mouse_captured && !self.cursor_freed {
            self.set_fps_capture(true);
        }
    }

    fn toggle_fullscreen(&mut self) {
        if let Some(gpu) = &self.gpu {
            self.fullscreen = !self.fullscreen;
            if self.fullscreen {
                gpu.window.set_fullscreen(Some(Fullscreen::Borderless(None)));
            } else {
                gpu.window.set_fullscreen(None);
            }
        }
    }
}

impl ApplicationHandler for MohApp {
    fn resumed(&mut self, event_loop: &ActiveEventLoop) {
        if self.gpu.is_none() {
            // setting window_size = <width>x<height>: size of the picture area at start
            let size = gpu::cfg("window_size", "1600x900");
            let (w, h) = size.split_once('x').and_then(|(w, h)| Some((w.trim().parse().ok()?, h.trim().parse().ok()?)))
                .filter(|&(w, h): &(u32, u32)| (320..=16384).contains(&w) && (180..=16384).contains(&h)).unwrap_or((1600, 900));
            let attrs = Window::default_attributes()
                .with_title("Medal of Honor: Vanguard | X = Enter or click | O = C | Triangle = Esc | Square = R | F11: Fullscreen")
                .with_active(!background_test())
                .with_inner_size(PhysicalSize::new(w, h));
            let win = Arc::new(event_loop.create_window(attrs).expect("create_window"));
            self.gpu = Some(GpuState::new(win, self._fb_cb));
        }
    }

    fn device_event(&mut self, _el: &ActiveEventLoop, _id: DeviceId, event: DeviceEvent) {
        if let DeviceEvent::MouseMotion { delta: (dx, dy) } = event {
            if self.mouse_captured && !self.input.is_null() {
                unsafe {
                    (*self.input).mouse_dx += dx as f32;
                    (*self.input).mouse_dy += dy as f32;
                }
            }
        }
    }

    fn window_event(&mut self, event_loop: &ActiveEventLoop, _id: WindowId, event: WindowEvent) {
        match event {
            WindowEvent::CloseRequested => {
                RUNNING.store(false, Ordering::SeqCst);
                event_loop.exit();
            }
            WindowEvent::Resized(sz) => {
                    if let Some(gpu) = &mut self.gpu {
                    gpu.resize(sz.width, sz.height);
                }
            }
            WindowEvent::Focused(true) => { self.focused = true; }
            WindowEvent::Focused(false) => {
                self.focused = false;
                // Alt-Tab etc.: key-up events go to the other window, so drop everything.
                if self.mouse_captured { self.set_fps_capture(false); } else { self.release_all(); }
            }
            WindowEvent::MouseWheel { delta, .. } => {
                if !self.input.is_null() {
                    let dy = match delta {
                        MouseScrollDelta::LineDelta(_, y) => y,
                        MouseScrollDelta::PixelDelta(p) => p.y as f32,
                    };
                    if dy.abs() > 0.01 {
                        // Menu mode: D-pad up/down. FPS mode: CIRCLE (change weapon).
                        let bit = if self.mouse_captured { PAD_CIRCLE }
                                  else if dy > 0.0 { PAD_UP } else { PAD_DOWN };
                        self.pulse(bit);
                    }
                }
            }
            WindowEvent::MouseInput { state, button, .. } => {
                let pressed = state == ElementState::Pressed;
                if button == MouseButton::Middle && pressed {
                    self.toggle_capture();
                    return;
                }
                if !self.input.is_null() {
                    if self.mouse_captured {
                        let bit: u16 = match button {
                            MouseButton::Left => PAD_R1,    // fire
                            MouseButton::Right => PAD_L1,   // aim down sights
                            MouseButton::Back => PAD_R3,    // melee
                            MouseButton::Forward => PAD_R2, // grenade
                            _ => 0,
                        };
                        unsafe {
                            if pressed { (*self.input).pad_buttons |= bit; }
                            else { (*self.input).pad_buttons &= !bit; }
                        }
                    } else {
                        match button {
                            MouseButton::Left => {
                                unsafe {
                                    if pressed { (*self.input).pad_buttons |= PAD_CROSS; }
                                    else { (*self.input).pad_buttons &= !PAD_CROSS; }
                                }
                            }
                            MouseButton::Right => {
                                let bit = PAD_TRIANGLE; // Back
                                unsafe {
                                    if pressed { (*self.input).pad_buttons |= bit; }
                                    else { (*self.input).pad_buttons &= !bit; }
                                }
                            }
                            _ => {}
                        }
                    }
                }
            }
            WindowEvent::KeyboardInput { event, .. } => {
                let pressed = event.state == ElementState::Pressed;
                if let PhysicalKey::Code(code) = event.physical_key {
                    if code == KeyCode::F1 && pressed {
                        self.toggle_capture();
                        return;
                    }
                    if code == KeyCode::F11 && pressed {
                        self.toggle_fullscreen();
                        return;
                    }
                    match code {
                        KeyCode::KeyW => self.keys_wasd[0] = pressed,
                        KeyCode::KeyS => self.keys_wasd[1] = pressed,
                        KeyCode::KeyA => self.keys_wasd[2] = pressed,
                        KeyCode::KeyD => self.keys_wasd[3] = pressed,
                        KeyCode::ArrowUp => self.keys_look[0] = pressed && self.mouse_captured,
                        KeyCode::ArrowDown => self.keys_look[1] = pressed && self.mouse_captured,
                        KeyCode::ArrowLeft => self.keys_look[2] = pressed && self.mouse_captured,
                        KeyCode::ArrowRight => self.keys_look[3] = pressed && self.mouse_captured,
                        _ => {}
                    }
                    if event.repeat { return; }
                    if !self.input.is_null() {
                        let bit = key_bit(code, self.mouse_captured);
                        unsafe {
                            if pressed { (*self.input).pad_buttons |= bit; }
                            else { (*self.input).pad_buttons &= !bit; }
                            (*self.input).ly = (if self.keys_wasd[1] { 1.0 } else { 0.0 })
                                - (if self.keys_wasd[0] { 1.0 } else { 0.0 });
                            (*self.input).lx = (if self.keys_wasd[3] { 1.0 } else { 0.0 })
                                - (if self.keys_wasd[2] { 1.0 } else { 0.0 });
                            // Keyboard look (captured mode); mouse motion adds on top in the HLE.
                            (*self.input).ry = (if self.keys_look[1] { 1.0 } else { 0.0 })
                                - (if self.keys_look[0] { 1.0 } else { 0.0 });
                            (*self.input).rx = (if self.keys_look[3] { 1.0 } else { 0.0 })
                                - (if self.keys_look[2] { 1.0 } else { 0.0 });
                        }
                    }
                }
            }
            WindowEvent::RedrawRequested => {
                // Cap the presenter at the refresh rate of the screen: some drivers ignore FIFO when the swapchain is
                // not composited, and an uncapped loop steals a core from the game thread.
                {
                    static LAST: std::sync::Mutex<Option<std::time::Instant>> = std::sync::Mutex::new(None);
                    static HZ: std::sync::Mutex<(u32, u32)> = std::sync::Mutex::new((0, 60_000)); // frame count, refresh rate in mHz
                    let mut hz = HZ.lock().unwrap();
                    if hz.0 % 256 == 0 {
                        hz.1 = self.gpu.as_ref().and_then(|g| g.window.current_monitor()).and_then(|m| m.refresh_rate_millihertz()).unwrap_or(60_000).clamp(30_000, 360_000);
                    }
                    hz.0 = hz.0.wrapping_add(1);
                    let hz = hz.1;
                    // a little shorter than one refresh: vsync does the exact timing
                    let frame = std::time::Duration::from_micros(980_000_000 / hz as u64);
                    let mut last = LAST.lock().unwrap();
                    if let Some(t) = *last {
                        let el = t.elapsed();
                        if el < frame { std::thread::sleep(frame - el); }
                    }
                    *last = Some(std::time::Instant::now());
                }
                if self.wheel_pulse_frames > 0 {
                    self.wheel_pulse_frames -= 1;
                    if self.wheel_pulse_frames == 0 && !self.input.is_null() && self.wheel_bit != 0 {
                        unsafe { (*self.input).pad_buttons &= !self.wheel_bit; }
                        self.wheel_bit = 0;
                    }
                }
                self.update_capture();
                if let Some(gpu) = &mut self.gpu {
                    gpu.render();
                    gpu.window.request_redraw();
                }
            }
            _ => {}
        }
    }
}

#[no_mangle]
pub extern "C" fn moh_render_run_window(fb_cb: FrameCallback, input: *mut MohFpsInput) {
    std::panic::set_hook(Box::new(|info| {
        let msg = format!("\n=== [RUST PANIC] ===\n{}\n", info);
        eprintln!("{}", msg);
        if let Ok(mut p) = std::env::current_exe() {
            p.set_file_name("crash.log");
            if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(p) {
                use std::io::Write;
                let _ = f.write_all(msg.as_bytes());
            }
        }
    }));
    // renderer = hw (default) | sw: the GS thread switches at the first displayed frame after the
    // GPU device exists; without dual source blending the software renderer stays on.
    unsafe { gs_hw_enable((gpu::cfg("renderer", "hw") != "sw") as i32); }
    RUNNING.store(true, Ordering::SeqCst);
    let event_loop = EventLoop::new().expect("winit EventLoop");
    event_loop.set_control_flow(ControlFlow::Poll);
    let mut app = MohApp {
        gpu: None,
        _fb_cb: fb_cb,
        input,
        keys_wasd: [false; 4],
        keys_look: [false; 4],
        mouse_captured: false,
        cursor_freed: false,
        focused: true,
        fullscreen: false,
        wheel_pulse_frames: 0,
        wheel_bit: 0,
    };
    let _ = event_loop.run_app(&mut app);
    RUNNING.store(false, Ordering::SeqCst);
}

#[no_mangle]
pub extern "C" fn moh_render_is_running() -> i32 {
    if RUNNING.load(Ordering::SeqCst) { 1 } else { 0 }
}
